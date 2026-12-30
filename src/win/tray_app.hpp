#pragma once

#include "win/recording_orchestrator.hpp"

#include <filesystem>
#include <functional>
#include <memory>
#include <string>

namespace calltap::win {

// Native zero-dependency Win32 System Tray UI (Shell_NotifyIconW v4).
// Renders crisp anti-aliased status icons (Idle / Recording Red / Paused Amber),
// handles TaskbarCreated recovery, WM_ENDSESSION clean finalization, live tooltips,
// manual process recording menu, config hot-reload, and HKCU Run autostart toggle.
class TrayApp {
public:
    using ReloadConfigCallback = std::function<bool(std::string* error_out)>;

    TrayApp(RecordingOrchestrator* orchestrator,
            std::filesystem::path config_path,
            ReloadConfigCallback on_reload_config);
    ~TrayApp();

    TrayApp(const TrayApp&) = delete;
    TrayApp& operator=(const TrayApp&) = delete;

    // Creates hidden message window & tray icon and enters Win32 message loop until exit.
    int Run();

    // Thread-safe hooks callable from background orchestrator threads.
    void PostRefreshStatus();
    void PostShowBalloon(const std::string& title, const std::string& message, bool is_warning);

    // Registry HKCU\Software\Microsoft\Windows\CurrentVersion\Run helpers.
    static bool IsAutoStartEnabled();
    static bool SetAutoStartEnabled(bool enable);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace calltap::win
