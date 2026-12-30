#include "core/trigger_engine.hpp"

#include <algorithm>

namespace calltap {

TriggerEngine::TriggerEngine(const AppConfig& config) : config_(config) {}

void TriggerEngine::UpdateConfig(const AppConfig& config) {
    config_ = config;
    for (auto& [pid, app] : apps_) {
        if (const TargetRule* rule = MatchExecutable(app.exe)) {
            app.rule = *rule;
            app.display_name = rule->display_name;
        }
    }
}

void TriggerEngine::SetPaused(bool paused) {
    paused_ = paused;
}

const TargetRule* TriggerEngine::MatchExecutable(std::string_view exe_name) const {
    const std::string target_low = ToLowerAscii(std::string(exe_name));
    for (const auto& rule : config_.targets) {
        if (ToLowerAscii(rule.exe) == target_low) {
            return &rule;
        }
    }
    return nullptr;
}

std::string TriggerEngine::PickPreferredMicEndpoint(const TrackedApp& app) const {
    for (const auto& [key, s] : app.sessions) {
        if (s.flow == AudioFlow::Capture && s.active && !s.endpoint_id.empty()) {
            return s.endpoint_id;
        }
    }
    for (const auto& [key, s] : app.sessions) {
        if (s.flow == AudioFlow::Capture && !s.endpoint_id.empty()) {
            return s.endpoint_id;
        }
    }
    return {};
}

std::vector<uint32_t> TriggerEngine::CollectMatchedPids(const TrackedApp& app) const {
    std::set<uint32_t> pids;
    pids.insert(app.root_pid);
    for (const auto& [key, s] : app.sessions) {
        if (s.session_pid != 0) {
            pids.insert(s.session_pid);
        }
    }
    return std::vector<uint32_t>(pids.begin(), pids.end());
}

bool TriggerEngine::EvaluateCondition(const TrackedApp& app, int64_t /*now_ms*/) const {
    bool has_active_capture = false;
    bool has_active_render = false;

    for (const auto& [key, s] : app.sessions) {
        if (!s.active) {
            continue;
        }
        if (s.flow == AudioFlow::Capture) {
            has_active_capture = true;
        } else if (s.flow == AudioFlow::Render) {
            has_active_render = true;
        }
    }

    switch (app.rule.trigger) {
        case TriggerMode::Capture:
            return has_active_capture;
        case TriggerMode::Both:
            return has_active_capture && has_active_render;
        case TriggerMode::Render:
            if (!has_active_render) {
                return false;
            }
            if (app.has_meter_updates && app.last_render_level < app.rule.render_rms_threshold) {
                return false;
            }
            return true;
    }
    return false;
}

void TriggerEngine::EvaluateAppLocked(TrackedApp& app,
                                      int64_t now_ms,
                                      std::vector<TriggerCommand>& cmds) {
    if (app.is_manual) {
        // Manual sessions remain active until explicitly stopped, but still track mic & child PIDs
        if (app.state == AppCallState::Recording) {
            const std::string mic_ep = PickPreferredMicEndpoint(app);
            const auto pids = CollectMatchedPids(app);
            if ((!mic_ep.empty() && mic_ep != app.last_reported_mic_endpoint) ||
                pids != app.last_reported_pids) {
                app.last_reported_mic_endpoint = mic_ep;
                app.last_reported_pids = pids;
                TriggerCommand upd;
                upd.kind = TriggerCommandKind::UpdateRecording;
                upd.recording_id = app.recording_id;
                upd.root_pid = app.root_pid;
                upd.exe = app.exe;
                upd.display_name = app.display_name;
                upd.trigger_mode = app.rule.trigger;
                upd.preferred_mic_endpoint_id = mic_ep;
                upd.matched_pids = pids;
                upd.is_manual = true;
                cmds.push_back(std::move(upd));
            }
        }
        return;
    }

    const bool condition_met = EvaluateCondition(app, now_ms);
    const double grace_sec = app.rule.grace_period_sec.value_or(config_.grace_period_sec);
    const double min_dur_sec = app.rule.min_duration_sec.value_or(config_.min_duration_sec);
    const int64_t grace_ms = static_cast<int64_t>(grace_sec * 1000.0);
    const int64_t onset_ms = static_cast<int64_t>(app.rule.render_onset_sec * 1000.0);

    auto start_recording = [&]() {
        app.state = AppCallState::Recording;
        app.recording_id = next_recording_id_++;
        app.started_ms = now_ms;
        app.grace_since_ms = 0;
        app.last_reported_mic_endpoint = PickPreferredMicEndpoint(app);
        app.last_reported_pids = CollectMatchedPids(app);

        TriggerCommand cmd;
        cmd.kind = TriggerCommandKind::StartRecording;
        cmd.recording_id = app.recording_id;
        cmd.root_pid = app.root_pid;
        cmd.exe = app.exe;
        cmd.display_name = app.display_name;
        cmd.trigger_mode = app.rule.trigger;
        cmd.preferred_mic_endpoint_id = app.last_reported_mic_endpoint;
        cmd.matched_pids = app.last_reported_pids;
        cmd.is_manual = false;
        cmd.reason = "auto_trigger";
        cmds.push_back(std::move(cmd));
    };

    switch (app.state) {
        case AppCallState::Idle: {
            if (paused_ || !condition_met) {
                break;
            }
            if (app.rule.trigger == TriggerMode::Render && onset_ms > 0) {
                app.state = AppCallState::RenderOnsetPending;
                app.onset_since_ms = now_ms;
            } else {
                start_recording();
            }
            break;
        }

        case AppCallState::RenderOnsetPending: {
            if (paused_ || !condition_met) {
                app.state = AppCallState::Idle;
                app.onset_since_ms = 0;
            } else if ((now_ms - app.onset_since_ms) >= onset_ms) {
                start_recording();
            }
            break;
        }

        case AppCallState::Recording: {
            if (!condition_met) {
                if (grace_ms <= 0) {
                    TriggerCommand stop;
                    stop.kind = TriggerCommandKind::StopRecording;
                    stop.recording_id = app.recording_id;
                    stop.root_pid = app.root_pid;
                    stop.exe = app.exe;
                    stop.display_name = app.display_name;
                    stop.discard_if_short = true;
                    stop.min_duration_sec = min_dur_sec;
                    stop.reason = "session_ended";
                    cmds.push_back(std::move(stop));

                    app.state = AppCallState::Idle;
                    app.recording_id = 0;
                    app.grace_since_ms = 0;
                } else {
                    app.state = AppCallState::GracePeriod;
                    app.grace_since_ms = now_ms;
                }
            } else {
                // Check if preferred mic endpoint or matched child PIDs updated mid-call
                const std::string mic_ep = PickPreferredMicEndpoint(app);
                const auto pids = CollectMatchedPids(app);
                if ((!mic_ep.empty() && mic_ep != app.last_reported_mic_endpoint) ||
                    pids != app.last_reported_pids) {
                    app.last_reported_mic_endpoint = mic_ep;
                    app.last_reported_pids = pids;
                    TriggerCommand upd;
                    upd.kind = TriggerCommandKind::UpdateRecording;
                    upd.recording_id = app.recording_id;
                    upd.root_pid = app.root_pid;
                    upd.exe = app.exe;
                    upd.display_name = app.display_name;
                    upd.trigger_mode = app.rule.trigger;
                    upd.preferred_mic_endpoint_id = mic_ep;
                    upd.matched_pids = pids;
                    upd.is_manual = false;
                    cmds.push_back(std::move(upd));
                }
            }
            break;
        }

        case AppCallState::GracePeriod: {
            if (condition_met) {
                // Call resumed / device reconnected before grace timeout -> merge seamlessly!
                app.state = AppCallState::Recording;
                app.grace_since_ms = 0;
                const std::string mic_ep = PickPreferredMicEndpoint(app);
                const auto pids = CollectMatchedPids(app);
                if ((!mic_ep.empty() && mic_ep != app.last_reported_mic_endpoint) ||
                    pids != app.last_reported_pids) {
                    app.last_reported_mic_endpoint = mic_ep;
                    app.last_reported_pids = pids;
                    TriggerCommand upd;
                    upd.kind = TriggerCommandKind::UpdateRecording;
                    upd.recording_id = app.recording_id;
                    upd.root_pid = app.root_pid;
                    upd.exe = app.exe;
                    upd.display_name = app.display_name;
                    upd.trigger_mode = app.rule.trigger;
                    upd.preferred_mic_endpoint_id = mic_ep;
                    upd.matched_pids = pids;
                    cmds.push_back(std::move(upd));
                }
            } else if ((now_ms - app.grace_since_ms) >= grace_ms) {
                TriggerCommand stop;
                stop.kind = TriggerCommandKind::StopRecording;
                stop.recording_id = app.recording_id;
                stop.root_pid = app.root_pid;
                stop.exe = app.exe;
                stop.display_name = app.display_name;
                stop.discard_if_short = true;
                stop.min_duration_sec = min_dur_sec;
                stop.reason = "grace_period_expired";
                cmds.push_back(std::move(stop));

                app.state = AppCallState::Idle;
                app.recording_id = 0;
                app.grace_since_ms = 0;
            }
            break;
        }
    }
}

std::vector<TriggerCommand> TriggerEngine::OnSessionEvent(const AudioSessionSnapshot& ev, int64_t now_ms) {
    std::vector<TriggerCommand> cmds;
    if (ev.root_pid == 0) {
        return cmds;
    }

    auto it = apps_.find(ev.root_pid);
    if (it == apps_.end()) {
        if (ev.removed) {
            return cmds;
        }
        const TargetRule* rule = MatchExecutable(ev.root_exe);
        if (!rule) {
            return cmds;
        }
        TrackedApp app;
        app.root_pid = ev.root_pid;
        app.exe = ev.root_exe;
        app.display_name = rule->display_name;
        app.rule = *rule;
        auto [inserted, _] = apps_.emplace(ev.root_pid, std::move(app));
        it = inserted;
    }

    TrackedApp& app = it->second;
    if (ev.removed) {
        app.sessions.erase(ev.session_key);
    } else {
        app.sessions[ev.session_key] = ev;
    }

    EvaluateAppLocked(app, now_ms, cmds);

    if (app.state == AppCallState::Idle && app.sessions.empty() && !app.is_manual) {
        apps_.erase(it);
    }
    return cmds;
}

std::vector<TriggerCommand> TriggerEngine::OnRenderMeter(uint32_t root_pid,
                                                         float peak_or_rms,
                                                         int64_t now_ms) {
    std::vector<TriggerCommand> cmds;
    auto it = apps_.find(root_pid);
    if (it == apps_.end()) {
        return cmds;
    }
    it->second.has_meter_updates = true;
    it->second.last_render_level = peak_or_rms;
    EvaluateAppLocked(it->second, now_ms, cmds);
    return cmds;
}

std::vector<TriggerCommand> TriggerEngine::Tick(int64_t now_ms) {
    std::vector<TriggerCommand> cmds;
    for (auto it = apps_.begin(); it != apps_.end();) {
        EvaluateAppLocked(it->second, now_ms, cmds);
        if (it->second.state == AppCallState::Idle && it->second.sessions.empty() && !it->second.is_manual) {
            it = apps_.erase(it);
        } else {
            ++it;
        }
    }
    return cmds;
}

std::vector<TriggerCommand> TriggerEngine::StartManualRecording(uint32_t root_pid,
                                                                std::string exe,
                                                                std::string display_name,
                                                                std::string preferred_mic_endpoint_id,
                                                                int64_t now_ms) {
    std::vector<TriggerCommand> cmds;
    auto& app = apps_[root_pid];
    if (app.state == AppCallState::Recording || app.state == AppCallState::GracePeriod) {
        // Already recording this process tree; promote to manual so grace timeout won't cut it short
        app.is_manual = true;
        app.state = AppCallState::Recording;
        app.grace_since_ms = 0;
        return cmds;
    }

    app.root_pid = root_pid;
    app.exe = std::move(exe);
    app.display_name = display_name.empty() ? app.exe : std::move(display_name);
    app.is_manual = true;
    app.state = AppCallState::Recording;
    app.recording_id = next_recording_id_++;
    app.started_ms = now_ms;
    app.grace_since_ms = 0;
    app.last_reported_mic_endpoint = preferred_mic_endpoint_id.empty()
                                         ? PickPreferredMicEndpoint(app)
                                         : std::move(preferred_mic_endpoint_id);
    app.last_reported_pids = CollectMatchedPids(app);

    TriggerCommand cmd;
    cmd.kind = TriggerCommandKind::StartRecording;
    cmd.recording_id = app.recording_id;
    cmd.root_pid = app.root_pid;
    cmd.exe = app.exe;
    cmd.display_name = app.display_name;
    cmd.trigger_mode = app.rule.trigger;
    cmd.preferred_mic_endpoint_id = app.last_reported_mic_endpoint;
    cmd.matched_pids = app.last_reported_pids;
    cmd.is_manual = true;
    cmd.reason = "manual_start";
    cmds.push_back(std::move(cmd));
    return cmds;
}

std::vector<TriggerCommand> TriggerEngine::StopRecordingById(uint64_t recording_id,
                                                             std::string reason,
                                                             int64_t /*now_ms*/) {
    std::vector<TriggerCommand> cmds;
    for (auto it = apps_.begin(); it != apps_.end(); ++it) {
        TrackedApp& app = it->second;
        if (app.recording_id == recording_id &&
            (app.state == AppCallState::Recording || app.state == AppCallState::GracePeriod)) {
            TriggerCommand stop;
            stop.kind = TriggerCommandKind::StopRecording;
            stop.recording_id = app.recording_id;
            stop.root_pid = app.root_pid;
            stop.exe = app.exe;
            stop.display_name = app.display_name;
            stop.is_manual = app.is_manual;
            stop.discard_if_short = false; // Explicit user stop always keeps the recording
            stop.min_duration_sec = 0.0;
            stop.reason = std::move(reason);
            cmds.push_back(std::move(stop));

            app.state = AppCallState::Idle;
            app.is_manual = false;
            app.recording_id = 0;
            app.grace_since_ms = 0;
            if (app.sessions.empty()) {
                apps_.erase(it);
            }
            break;
        }
    }
    return cmds;
}

std::vector<TriggerCommand> TriggerEngine::StopAll(std::string reason, int64_t /*now_ms*/) {
    std::vector<TriggerCommand> cmds;
    for (auto& [pid, app] : apps_) {
        if (app.state == AppCallState::Recording || app.state == AppCallState::GracePeriod) {
            TriggerCommand stop;
            stop.kind = TriggerCommandKind::StopRecording;
            stop.recording_id = app.recording_id;
            stop.root_pid = app.root_pid;
            stop.exe = app.exe;
            stop.display_name = app.display_name;
            stop.is_manual = app.is_manual;
            stop.discard_if_short = !app.is_manual;
            stop.min_duration_sec = app.rule.min_duration_sec.value_or(config_.min_duration_sec);
            stop.reason = reason;
            cmds.push_back(std::move(stop));

            app.state = AppCallState::Idle;
            app.is_manual = false;
            app.recording_id = 0;
            app.grace_since_ms = 0;
        }
    }
    return cmds;
}

std::vector<ActiveRecordingSummary> TriggerEngine::ActiveRecordings() const {
    std::vector<ActiveRecordingSummary> out;
    for (const auto& [pid, app] : apps_) {
        if (app.state == AppCallState::Recording || app.state == AppCallState::GracePeriod) {
            ActiveRecordingSummary s;
            s.recording_id = app.recording_id;
            s.root_pid = app.root_pid;
            s.exe = app.exe;
            s.display_name = app.display_name;
            s.is_manual = app.is_manual;
            s.in_grace_period = (app.state == AppCallState::GracePeriod);
            s.started_ms = app.started_ms;
            out.push_back(std::move(s));
        }
    }
    return out;
}

} // namespace calltap
