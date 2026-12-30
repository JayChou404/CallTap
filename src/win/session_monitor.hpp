#pragma once

#include "core/trigger_engine.hpp"
#include "core/types.hpp"

#include <atomic>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <queue>
#include <string>
#include <thread>
#include <vector>

struct IAudioSessionControl;
struct IMMDeviceEnumerator;
struct IAudioSessionManager2;

namespace calltap::win {

struct AudioEndpointInfo {
    std::string id;
    std::string friendly_name;
    bool is_default_console = false;
    bool is_default_comms = false;
};

// Monitors ALL active Windows 11 audio endpoints (eCapture + eRender) via
// IMMNotificationClient, IAudioSessionManager2, IAudioSessionNotification, and
// IAudioSessionEvents. Never performs blocking COM work on audiosrv RPC callbacks;
// marshals all events onto a dedicated Control MTA worker thread.
class SessionMonitor {
public:
    using SessionEventCallback = std::function<void(const AudioSessionSnapshot&)>;
    using RenderMeterCallback = std::function<void(uint32_t root_pid, float peak)>;
    using DefaultDeviceChangedCallback = std::function<void(AudioFlow flow, const std::string& device_id)>;
    using WhitelistMatcher = std::function<bool(const std::string& exe_name)>;

    SessionMonitor();
    ~SessionMonitor();

    SessionMonitor(const SessionMonitor&) = delete;
    SessionMonitor& operator=(const SessionMonitor&) = delete;

    bool Start(WhitelistMatcher matcher,
               SessionEventCallback on_session,
               RenderMeterCallback on_render_meter,
               DefaultDeviceChangedCallback on_default_device_changed);
    void Stop();

    void UpdateWhitelistMatcher(WhitelistMatcher matcher);

    // Enumerate all active capture (microphone) endpoints with friendly names.
    static std::vector<AudioEndpointInfo> EnumerateCaptureEndpoints();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace calltap::win
