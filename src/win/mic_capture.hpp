#pragma once

#include "core/spsc_ring.hpp"
#include "core/types.hpp"
#include "win/process_loopback.hpp"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace calltap::win {

// Shared local microphone WASAPI capture engine supporting:
// - On-demand activation (closes microphone cleanly when 0 active recordings -> no idle privacy dot!)
// - Lock-free SPSC fan-out to multiple concurrent recording sessions
// - Dynamic endpoint tracking (pinned config device -> target app's active eCapture -> eCommunications -> eConsole)
// - Seamless Bluetooth HFP / USB headset hot-swap recovery
// - Configurable RAW / Default / Communications (+ Win11 22621+ AEC) stream modes
class SharedMicCapture {
public:
    using DeviceSwitchedCallback = std::function<void(const std::string& friendly_name, bool is_hot_swap)>;

    SharedMicCapture() = default;
    ~SharedMicCapture();

    SharedMicCapture(const SharedMicCapture&) = delete;
    SharedMicCapture& operator=(const SharedMicCapture&) = delete;

    void Configure(MicProcessingMode mode,
                   std::string pinned_device_id,
                   bool follow_target_mic,
                   DeviceSwitchedCallback on_device_switched);

    // Subscribe a recording session's SPSC ring buffer. Automatically starts capture if first subscriber.
    void AddSubscriber(uint64_t recording_id,
                       std::shared_ptr<AudioRingBuffer> ring,
                       const std::string& preferred_endpoint_id);

    // Update preferred endpoint (e.g. target VoIP app switched mic to Bluetooth HFP mid-call).
    void UpdatePreferredEndpoint(uint64_t recording_id, const std::string& preferred_endpoint_id);

    // Remove subscriber; automatically stops mic capture once the last subscriber leaves.
    void RemoveSubscriber(uint64_t recording_id);

    // Called by SessionMonitor when Windows default capture endpoint changes.
    void NotifyDefaultCaptureChanged(const std::string& new_default_id);

    void Stop();

private:
    struct Subscriber {
        uint64_t recording_id = 0;
        std::shared_ptr<AudioRingBuffer> ring;
        std::string preferred_endpoint_id;
    };

    void EnsureRunningLocked();
    void StopWorker();
    std::string SelectTargetEndpointLocked() const;
    void ThreadMain();

    mutable std::mutex mtx_;
    MicProcessingMode processing_mode_ = MicProcessingMode::Raw;
    std::string pinned_device_id_;
    bool follow_target_mic_ = true;
    DeviceSwitchedCallback on_device_switched_;

    std::vector<Subscriber> subscribers_;
    std::string active_requested_endpoint_;

    void* stop_event_ = nullptr;    // Win32 HANDLE
    void* reopen_event_ = nullptr;  // Win32 HANDLE (signals immediate endpoint hot-swap)
    std::atomic<bool> stop_requested_{false};
    std::atomic<bool> running_{false};
    std::thread worker_;
};

} // namespace calltap::win
