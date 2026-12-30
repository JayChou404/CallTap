#pragma once

#include "core/trigger_engine.hpp"
#include "core/types.hpp"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace calltap::win {

struct OrchestratorStatus {
    bool paused = false;
    size_t monitored_target_count = 0;
    std::vector<ActiveRecordingSummary> active_recordings;
    size_t pending_post_jobs = 0;
};

// Central coordinator tying together SessionMonitor, TriggerEngine, SharedMicCapture,
// concurrent per-call ProcessLoopback + QpcTimelineAligner + StreamingRf64WavWriter sessions,
// startup crash recovery, background FLAC/JSON/Hook post-processing, and low-disk alerts.
class RecordingOrchestrator {
public:
    using StatusChangedCallback = std::function<void()>;
    using NotificationCallback = std::function<void(const std::string& title, const std::string& message, bool is_warning)>;

    RecordingOrchestrator(std::filesystem::path base_dir, AppConfig initial_config);
    ~RecordingOrchestrator();

    RecordingOrchestrator(const RecordingOrchestrator&) = delete;
    RecordingOrchestrator& operator=(const RecordingOrchestrator&) = delete;

    bool Start(StatusChangedCallback on_status_changed, NotificationCallback on_notification);
    void Stop(); // Synchronously finalizes all active recordings cleanly (safe for WM_ENDSESSION)

    bool ReloadConfig(const AppConfig& new_config);
    void SetPaused(bool paused);
    bool IsPaused() const;

    void StartManualRecording(uint32_t root_pid, const std::string& exe, const std::string& display_name);
    void StopRecording(uint64_t recording_id);
    void StopAllRecordings();

    // Run orphan *.wav.recording crash recovery scan synchronously (also run automatically on Start).
    size_t RunCrashRecoveryScan();

    std::filesystem::path RecordingsDirectory() const;
    OrchestratorStatus GetStatus() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace calltap::win
