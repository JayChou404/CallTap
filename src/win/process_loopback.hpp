#pragma once

#include "core/spsc_ring.hpp"
#include "core/types.hpp"

#include <atomic>
#include <cstdint>
#include <memory>
#include <thread>

namespace calltap::win {

using AudioRingBuffer = SpscRingBuffer<AudioBlock, 512>;

// Windows 11 native process-tree targeted loopback capture using
// ActivateAudioInterfaceAsync(VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK) with
// PROCESS_LOOPBACK_MODE_INCLUDE_TARGET_PROCESS_TREE.
// Runs on a dedicated MMCSS "Pro Audio" MTA thread and pushes timestamped mono float32
// AudioBlocks into a wait-free SPSC ring buffer.
class ProcessLoopbackCapture {
public:
    ProcessLoopbackCapture() = default;
    ~ProcessLoopbackCapture();

    ProcessLoopbackCapture(const ProcessLoopbackCapture&) = delete;
    ProcessLoopbackCapture& operator=(const ProcessLoopbackCapture&) = delete;

    bool Start(uint32_t target_root_pid,
               uint32_t capture_sample_rate,
               std::shared_ptr<AudioRingBuffer> output_ring);
    void Stop();

    bool IsRunning() const noexcept { return running_.load(std::memory_order_acquire); }

private:
    void ThreadMain();

    uint32_t target_root_pid_ = 0;
    uint32_t capture_sample_rate_ = kDefaultSampleRate;
    std::shared_ptr<AudioRingBuffer> output_ring_;
    void* stop_event_ = nullptr; // Win32 HANDLE
    std::atomic<bool> running_{false};
    std::atomic<bool> stop_requested_{false};
    std::thread worker_;
};

} // namespace calltap::win
