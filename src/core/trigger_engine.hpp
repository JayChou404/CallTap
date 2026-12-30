#pragma once

#include "core/types.hpp"

#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace calltap {

enum class AudioFlow : uint8_t {
    Capture = 0, // Microphone session (eCapture)
    Render = 1,  // Playback session (eRender)
};

// Event fed by Windows SessionMonitor into the deterministic TriggerEngine state machine.
struct AudioSessionSnapshot {
    std::string session_key;   // Unique key: endpoint_id + "|" + session_instance_id
    std::string endpoint_id;   // IMMDevice ID (used to lock mic capture onto exact app mic)
    AudioFlow flow = AudioFlow::Capture;
    uint32_t session_pid = 0;  // Actual PID owning the audio session (may be child worker)
    uint32_t root_pid = 0;     // Resolved root PID matching a whitelisted TargetRule
    std::string root_exe;      // Matched executable basename (e.g. "CiscoJabber.exe")
    bool active = false;       // AudioSessionStateActive
    bool removed = false;      // Session expired/disconnected or endpoint removed
};

enum class TriggerCommandKind : uint8_t {
    StartRecording = 0,
    UpdateRecording = 1,
    StopRecording = 2,
};

struct TriggerCommand {
    TriggerCommandKind kind = TriggerCommandKind::StartRecording;
    uint64_t recording_id = 0;
    uint32_t root_pid = 0;
    std::string exe;
    std::string display_name;
    TriggerMode trigger_mode = TriggerMode::Capture;
    std::string preferred_mic_endpoint_id;
    std::vector<uint32_t> matched_pids;
    bool is_manual = false;
    bool discard_if_short = true;
    double min_duration_sec = 3.0;
    std::string reason;
};

struct ActiveRecordingSummary {
    uint64_t recording_id = 0;
    uint32_t root_pid = 0;
    std::string exe;
    std::string display_name;
    bool is_manual = false;
    bool in_grace_period = false;
    int64_t started_ms = 0;
};

// Deterministic, platform-independent auto-trigger state machine.
// Supports independent concurrent recordings per matched RootPID, configurable
// capture/render/both rules, render onset debounce, hang-up grace period with seamless
// reconnect cancellation, global auto-trigger pause, and manual override sessions.
class TriggerEngine {
public:
    explicit TriggerEngine(const AppConfig& config);

    void UpdateConfig(const AppConfig& config);
    void SetPaused(bool paused);
    bool IsPaused() const noexcept { return paused_; }

    // Find matching whitelist rule for an executable basename (case-insensitive).
    const TargetRule* MatchExecutable(std::string_view exe_name) const;

    // Feed audio session state updates (from IAudioSessionNotification / IAudioSessionEvents).
    std::vector<TriggerCommand> OnSessionEvent(const AudioSessionSnapshot& ev, int64_t now_ms);

    // Feed periodic render RMS meter observation for apps using TriggerMode::Render.
    std::vector<TriggerCommand> OnRenderMeter(uint32_t root_pid, float peak_or_rms, int64_t now_ms);

    // Periodic timer tick (e.g. every 250ms) to expire grace periods and render onset timers.
    std::vector<TriggerCommand> Tick(int64_t now_ms);

    // Manual override controls from System Tray UI.
    std::vector<TriggerCommand> StartManualRecording(uint32_t root_pid,
                                                     std::string exe,
                                                     std::string display_name,
                                                     std::string preferred_mic_endpoint_id,
                                                     int64_t now_ms);
    std::vector<TriggerCommand> StopRecordingById(uint64_t recording_id,
                                                  std::string reason,
                                                  int64_t now_ms);
    std::vector<TriggerCommand> StopAll(std::string reason, int64_t now_ms);

    std::vector<ActiveRecordingSummary> ActiveRecordings() const;

private:
    enum class AppCallState : uint8_t {
        Idle = 0,
        RenderOnsetPending = 1,
        Recording = 2,
        GracePeriod = 3,
    };

    struct TrackedApp {
        uint32_t root_pid = 0;
        std::string exe;
        std::string display_name;
        TargetRule rule;

        std::map<std::string, AudioSessionSnapshot> sessions;
        AppCallState state = AppCallState::Idle;
        uint64_t recording_id = 0;
        bool is_manual = false;
        int64_t started_ms = 0;
        int64_t onset_since_ms = 0;
        int64_t grace_since_ms = 0;
        float last_render_level = 1.0f; // Assume active if meter not separately provided
        bool has_meter_updates = false;
        std::string last_reported_mic_endpoint;
        std::vector<uint32_t> last_reported_pids;
    };

    bool EvaluateCondition(const TrackedApp& app, int64_t now_ms) const;
    std::string PickPreferredMicEndpoint(const TrackedApp& app) const;
    std::vector<uint32_t> CollectMatchedPids(const TrackedApp& app) const;
    void EvaluateAppLocked(TrackedApp& app, int64_t now_ms, std::vector<TriggerCommand>& cmds);

    AppConfig config_;
    bool paused_ = false;
    uint64_t next_recording_id_ = 1;
    std::map<uint32_t, TrackedApp> apps_; // Keyed by root_pid
};

} // namespace calltap
