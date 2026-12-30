#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <type_traits>

namespace calltap {

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4324) // Intentional cache-line alignment padding
#endif

// Wait-free single-producer, single-consumer (SPSC) ring buffer for real-time audio threads.
// Capacity must be a power of two. Zero dynamic allocations after construction; cache-line padded
// head/tail indices prevent false sharing between capture and mixer cores.
template <typename T, size_t Capacity>
class SpscRingBuffer {
    static_assert(Capacity >= 2 && (Capacity & (Capacity - 1)) == 0,
                  "SpscRingBuffer Capacity must be a power of two >= 2");
    static_assert(std::is_trivially_copyable_v<T> || std::is_move_assignable_v<T>,
                  "SpscRingBuffer element type must be copyable or movable");

public:
    SpscRingBuffer() : storage_(std::make_unique<T[]>(Capacity)) {}

    SpscRingBuffer(const SpscRingBuffer&) = delete;
    SpscRingBuffer& operator=(const SpscRingBuffer&) = delete;

    // Producer-only: push one item. Returns false if full (overflow counted).
    bool TryPush(const T& item) noexcept {
        const size_t head = head_.load(std::memory_order_relaxed);
        const size_t next = (head + 1) & kMask;
        if (next == tail_.load(std::memory_order_acquire)) {
            dropped_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        storage_[head] = item;
        head_.store(next, std::memory_order_release);
        return true;
    }

    // Producer-only: reserve slot in place for zero-copy construction.
    T* PreparePush() noexcept {
        const size_t head = head_.load(std::memory_order_relaxed);
        const size_t next = (head + 1) & kMask;
        if (next == tail_.load(std::memory_order_acquire)) {
            dropped_.fetch_add(1, std::memory_order_relaxed);
            return nullptr;
        }
        return &storage_[head];
    }

    void CommitPush() noexcept {
        const size_t head = head_.load(std::memory_order_relaxed);
        head_.store((head + 1) & kMask, std::memory_order_release);
    }

    // Consumer-only: pop one item. Returns false if empty.
    bool TryPop(T& out) noexcept {
        const size_t tail = tail_.load(std::memory_order_relaxed);
        if (tail == head_.load(std::memory_order_acquire)) {
            return false;
        }
        out = std::move(storage_[tail]);
        tail_.store((tail + 1) & kMask, std::memory_order_release);
        return true;
    }

    // Consumer-only: peek at front item without removing.
    const T* Peek() const noexcept {
        const size_t tail = tail_.load(std::memory_order_relaxed);
        if (tail == head_.load(std::memory_order_acquire)) {
            return nullptr;
        }
        return &storage_[tail];
    }

    void ConsumePeeked() noexcept {
        const size_t tail = tail_.load(std::memory_order_relaxed);
        tail_.store((tail + 1) & kMask, std::memory_order_release);
    }

    size_t SizeApprox() const noexcept {
        const size_t h = head_.load(std::memory_order_acquire);
        const size_t t = tail_.load(std::memory_order_acquire);
        return (h - t) & kMask;
    }

    bool Empty() const noexcept {
        return tail_.load(std::memory_order_acquire) == head_.load(std::memory_order_acquire);
    }

    uint64_t DroppedCount() const noexcept {
        return dropped_.load(std::memory_order_relaxed);
    }

    void Reset() noexcept {
        head_.store(0, std::memory_order_relaxed);
        tail_.store(0, std::memory_order_relaxed);
        dropped_.store(0, std::memory_order_relaxed);
    }

private:
    static constexpr size_t kMask = Capacity - 1;

    std::unique_ptr<T[]> storage_;
    alignas(64) std::atomic<size_t> head_{0};
    alignas(64) std::atomic<size_t> tail_{0};
    alignas(64) std::atomic<uint64_t> dropped_{0};
};

#ifdef _MSC_VER
#pragma warning(pop)
#endif

} // namespace calltap
